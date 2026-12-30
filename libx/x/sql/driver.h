/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef X_SQL_DRIVER_H
#define X_SQL_DRIVER_H

#include <stdint.h>

#include <x/base/base.h>
#include <x/base/event.h>

/** One physical session. The caller serializes all steps on a session. */
XDEF_HANDLE(xSqlSession);

XDEF_ENUM(xSqlType){
  xSqlType_Null, xSqlType_Bool, xSqlType_Int,  xSqlType_UInt,
  xSqlType_Real, xSqlType_Text, xSqlType_Blob,
};

/** Text and blob lengths are in bytes. Empty values are distinct from NULL. */
XDEF_STRUCT(xSqlValue) {
  xSqlType type;
  union {
    bool        boolean;
    int64_t     integer;
    uint64_t    uinteger;
    double      real;
    const void *data;
  } as;
  size_t size;
};

XDEF_STRUCT(xSqlField) {
  const char *name;
  xSqlValue   value;
};

XDEF_ENUM(xSqlOp){
  xSqlOp_Connect, xSqlOp_Query, xSqlOp_Begin, xSqlOp_Commit, xSqlOp_Rollback,
};

XDEF_ENUM(xSqlErrorKind){
  xSqlError_Database,      xSqlError_Connect,     xSqlError_InvalidArgument, xSqlError_Encode,
  xSqlError_Decode,        xSqlError_OutOfMemory, xSqlError_Timeout,         xSqlError_Cancelled,
  xSqlError_CommitUnknown, xSqlError_Protocol,    xSqlError_Unsupported,     xSqlError_RowTooLarge,
};

XDEF_STRUCT(xSqlError) {
  xSqlErrorKind kind;
  int           code;        /**< Native error number, if available. */
  char          sqlstate[6]; /**< Five characters and NUL, or empty. */
  char          message[256];
};

/** Borrowed through the terminal step or destruction of the session. */
XDEF_STRUCT(xSqlRequest) {
  xSqlOp           op;
  const char      *url; /**< Only for Connect. */
  const char      *sql; /**< One statement, only for Query. */
  const xSqlValue *params;
  size_t           count;
  size_t           cache_capacity; /**< Per connection. Zero disables caching. */
  size_t           max_row_bytes;  /**< Limit on one row's variable length values. */
  uint64_t         timeout_ms;     /**< Nonzero time budget for this operation. */
  uint64_t         io_timeout_ms;  /**< Connect only. Default command budget for socket timeouts. */
  size_t           prefetch_rows;  /**< Query only. Maximum rows per driver batch, default one. */
};

XDEF_ENUM(xSqlStep){
  xSqlStep_Done,
  xSqlStep_Row,
  xSqlStep_Wait,
  xSqlStep_Error,
};

/** Zero before each step. Row fields are borrowed until the next step.
 * Wait borrows fd for the requested interests until the next step. Remove
 * the registration before stepping again, even if the fd number is unchanged.
 * On Done or Error, reusable means another command is safe on this session.
 * in_transaction includes failed transactions that still require rollback.
 */
XDEF_STRUCT(xSqlReply) {
  const xSqlField *fields;
  size_t           count;
  uint64_t         affected;
  int              fd;
  xEventMask       events;
  bool             reusable;
  bool             in_transaction;
  xSqlError        error;
};

/** Pass a request once, then NULL to continue after a row or readiness.
 * Connect starts with *session == NULL. The caller destroys any non-null
 * session, including after a failed connect. Only interrupt may race a step,
 * never destruction. A driver with no safe interrupt hook sets it to NULL.
 * Blocking drivers run on a bounded worker pool. A nonblocking driver may
 * offload initial DNS lookup and final cleanup to that same pool.
 */
XDEF_STRUCT(xSqlDriver) {
  const char *name;
  bool        blocking;
  xSqlStep (*step)(xSqlSession *session, const xSqlRequest *request, xSqlReply *reply);
  void (*interrupt)(xSqlSession session);
  void (*destroy)(xSqlSession session);
  /** Optional blocking cleanup for an abandoned cursor or transaction.
   * Return true only after the session is idle and safe to lend again. */
  bool (*reset)(xSqlSession session);
};

#endif // X_SQL_DRIVER_H
